#!/usr/bin/env python3
"""Pack actual private Android sensor reads into the native readonly ustar slot."""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import tarfile

CAPACITY = 8 * 1024 * 1024
MAX_ENTRIES = 512


class NativeTarInfo(tarfile.TarInfo):
    def create_ustar_header(self, info, encoding, errors):
        # The existing native reader requires NUL in both fixed-size fields.
        # Python's default ustar split can legally fill all100 name bytes.
        if len(info['name'].encode(encoding, errors)) >= 100:
            components = info['name'].split('/')
            for i in range(1, len(components)):
                prefix, name = '/'.join(components[:i]), '/'.join(components[i:])
                if len(prefix.encode(encoding, errors)) < 155 and len(name.encode(encoding, errors)) < 100:
                    info['prefix'], info['name'] = prefix, name
                    break
            else:
                raise ValueError('sensor path cannot fit the native ustar fields')
        return super().create_ustar_header(info, encoding, errors)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def build(capture, fallback, supplements=()):
    receipt = json.loads((capture / 'capture-complete.json').read_text())
    files, provenance = {}, {}
    for row in receipt['files']:
        name = row['path'].removeprefix('/')
        require(name and not name.startswith('/') and all(p not in ('.', '..') for p in name.split('/')),
                'invalid actual captured path')
        raw = (capture / 'private-files' / name).read_bytes()
        require(len(raw) == row['bytes'] and sha(raw) == row['sha256'], 'captured sensor input changed: ' + name)
        require(name not in files, 'duplicate captured sensor input: ' + name)
        files[name], provenance[name] = raw, 'current-capture'
    for supplement in supplements:
        extra = json.loads((supplement / 'capture-complete.json').read_text())
        for row in extra['files']:
            name = row['path'].removeprefix('/')
            require(name and not name.startswith('/') and all(p not in ('.', '..') for p in name.split('/')),
                    'invalid supplementary captured sensor path')
            raw = (supplement / 'private-files' / name).read_bytes()
            require(len(raw) == row['bytes'] and sha(raw) == row['sha256'], 'supplementary sensor input changed: ' + name)
            require(name not in files or files[name] == raw, 'conflicting actual sensor capture: ' + name)
            files[name], provenance[name] = raw, 'supplementary-capture'
    # These original factory groups are already read and hashed. Current reads
    # win when a group is present; no calibration value or registry ID is made.
    if fallback:
        previous = json.loads((fallback.parent.parent / 'actual-findings.json').read_text())
        require(previous['registry_group']['capture_valid'], 'retained factory group capture is not valid')
        identities = {row['name']: row for row in previous['registry_group']['files']}
        for path in sorted(fallback.iterdir()):
            if not path.is_file():
                continue
            name = 'mnt/vendor/persist/sensors/registry/registry/' + path.name
            if name not in files:
                raw = path.read_bytes(); identity = identities.get(path.name)
                require(identity and identity['capture_valid'] and len(raw) == identity['captured_bytes'] and
                        sha(raw) == identity['SHA256'], 'retained factory group changed: ' + path.name)
                files[name], provenance[name] = raw, 'retained-factory-group'
    metadata = (capture / 'private-metadata.txt').read_bytes()
    properties = {}
    for line in metadata.decode('utf-8', 'strict').splitlines():
        if not line.startswith('PROPERTY '):
            continue
        key, value = line[9:].split('=', 1)
        require(key and '/' not in key and len(key) <= 128 and key not in properties,
                'invalid or duplicate actual property')
        require('\0' not in value and len(value.encode()) < 4096, 'invalid actual property value')
        name = 'properties/' + key
        properties[key] = value
        files[name], provenance[name] = value.encode() + b'\0', 'actual-getprop'
    required = ('vendor/etc/sensors/sns_reg_config',
                'mnt/vendor/persist/sensors/registry/parsed_file_list.csv')
    require(all(name in files for name in required) and len(properties) == 5,
            'actual sensor config, parsed list or five properties missing')
    require(any(name.startswith('mnt/vendor/persist/sensors/registry/registry/sm8850_tcs3760_als.json')
                for name in files), 'actual TCS3760 registry groups missing')
    directories = set()
    for name in files:
        require(len(name) < 256, 'native sensor path exceeds256 bytes: ' + name)
        for parent in PurePosixPath(name).parents:
            if str(parent) != '.':
                directories.add(str(parent))
    require(len(files) + len(directories) <= MAX_ENTRIES, 'native sensor bundle entry count exceeded')
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode='w:', format=tarfile.USTAR_FORMAT) as tar:
        for name in sorted(directories):
            info = NativeTarInfo(name + '/'); info.type = tarfile.DIRTYPE; info.mode = 0o555
            tar.addfile(info)
        for name, raw in sorted(files.items()):
            info = NativeTarInfo(name); info.mode = 0o444; info.size = len(raw)
            tar.addfile(info, io.BytesIO(raw))
    packed = stream.getvalue()
    require(len(packed) <= CAPACITY and not len(packed) % 512, 'native sensor input capacity exceeded')
    with tarfile.open(fileobj=io.BytesIO(packed), mode='r:') as tar:
        restored = {member.name: tar.extractfile(member).read() for member in tar if member.isfile()}
    require(restored == files, 'ustar round-trip changed original sensor inputs')
    manifest = dict(bundle_sha256=sha(packed), bundle_bytes=len(packed), section_bytes=CAPACITY,
                    entry_count=len(files) + len(directories), file_count=len(files),
                    files=[dict(path='/' + name, bytes=len(raw), sha256=sha(raw),
                                source=provenance[name]) for name, raw in sorted(files.items())],
                    capture_manifest_sha256=sha((capture / 'capture-complete.json').read_bytes()),
                    metadata_sha256=sha(metadata), capture_run=str(capture),
                    supplementary_captures=[dict(run=str(s), manifest_sha256=sha((s / 'capture-complete.json').read_bytes()))
                                            for s in supplements],
                    private_local_only=True, actual_C_parser_passed=False, phone_operations=False)
    return packed, manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture-run', type=Path, required=True)
    parser.add_argument('--fallback-registry', type=Path)
    parser.add_argument('--supplement-run', type=Path, action='append', default=[])
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    require(not args.out.exists() and not args.out.with_suffix('.json').exists(), 'use a new private bundle output')
    packed, manifest = build(args.capture_run, args.fallback_registry, args.supplement_run)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(packed)
    args.out.with_suffix('.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(json.dumps({key: manifest[key] for key in ('bundle_sha256', 'bundle_bytes', 'file_count', 'entry_count')}, indent=2))


if __name__ == '__main__':
    main()
