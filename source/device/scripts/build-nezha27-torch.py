#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the nezha PMH0101 torch driver archive against actual XNU compile records."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
from kernel_target import ARCH, TRIPLE, check_object

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/nezha27-torch'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main():
    if ARCH != 'arm64e' or not TRIPLE.startswith('arm64e-apple-ios27.'):
        raise SystemExit('Torch requires the selected iPhone27 arm64e target')
    OUT.mkdir(parents=True, exist_ok=True)
    device = Path(os.environ['UNIXNU_DEVICE']).resolve()
    source = ROOT / 'kits/nezha/torch27'
    helper = load_module('torch_compile', ROOT / 'scripts/build-sheng-source-drivers.py')
    headers = load_module('torch_headers', ROOT / 'scripts/prepare-storage-headers.py').prepare(
        ROOT / 'refer/IOStorageFamily', '7edb88fbae296fb7c8ce2f64e115e116e566d51c', OUT / 'headers')
    base = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    records = {
        '.c': json.loads((base / 'bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(',')),
        '.cpp': json.loads((base / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(',')),
    }
    sources = [source / 'NezhaTorchCore.c', source / 'NezhaTorchRuntime.cpp']
    additions = [
        '-I', str(OUT / 'headers/include'),
        '-idirafter', str(Path(headers['sdk']) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'),
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(device / 'components/sm8850/kits'),
        '-I', str(ROOT / 'kits/nezha/cpu'),
        '-I', str(source),
        '-mgeneral-regs-only', '-Oz', '-fno-sanitize=signed-integer-overflow', '-Wno-unknown-warning-option', '-Wno-deprecated-volatile',
    ]
    rows, objects, errors = [], [], []
    for path in sources:
        obj = OUT / (path.stem + '.o')
        record = records[path.suffix]
        cmd = helper.compile_command(record, path, obj, [], additions)
        (OUT / (path.stem + '-command.json')).write_text(json.dumps(cmd, indent=2) + '\n')
        cp = subprocess.run(cmd, cwd=record['directory'], capture_output=True, text=True)
        (OUT / (path.stem + '.log')).write_text(cp.stdout + cp.stderr)
        rows.append({'source': str(path), 'sha256': sha(path), 'returncode': cp.returncode})
        if cp.returncode:
            errors.append(path.name)
        else:
            check_object(obj.read_bytes(), path.name)
            objects.append(obj)
    report = {'target': TRIPLE, 'sources': rows, 'hardware_verified': False}
    if errors:
        (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
        raise SystemExit('Torch compile failed: ' + ','.join(errors))
    archive = OUT / 'libNezha27Torch.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True)
    report['archive_sha256'] = sha(archive)
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('Built nezha27-torch archive with the selected iPhone27 XNU ABI')


if __name__ == '__main__':
    main()
