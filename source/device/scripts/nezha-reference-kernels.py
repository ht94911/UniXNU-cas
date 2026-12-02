#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Provide the prelinked reference kernels that the upstream ABI audits and binders read.

audit-storage-interface.py, build-virtio-mmio-bindings.py, audit-amfi-pmgr-contract.py,
build-sheng-platform-power.py, audit-mobile-graphics-legacy.py and build-gop-legacy-display.py qualify
their bindings against a prelinked kernel of this XNU source and the pinned iPad7,1 21H461 kernelcache:

  build/xnu-prelink/native-apfs-load-positive.macho            (IOStorageFamily)
  build/xnu-prelink/native-owner-ufs-rootauth3-candidate.macho (AppleMobileFileIntegrity, ApplePMGR)
  build/xnu-prelink/native-owner-mobile-graphics-candidate.macho (IOMobileGraphicsFamily)

Upstream does not ship them. Every kernel prelinked by "unixnu build kernel" from this source and donor
places the original components at the same addresses (fixed slide) and carries all OS-profile roots, so
one earlier output qualifies for all three names; umi links its display-reference.macho the same way.
The source is $NEZHA_REFERENCE_KERNEL, else the kernel/kernel.macho of this output directory (left by an
earlier build, for example the M1 configuration). Copies are taken, not links: the next prelink replaces
kernel.macho, while the audits pin the exact reference they qualified. Existing references are kept.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/xnu-prelink'
ORIGINAL = 'f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7'
NAMES = {
    'native-apfs-load-positive': ['com.apple.iokit.IOStorageFamily', 'com.apple.filesystems.apfs'],
    'native-owner-ufs-rootauth3-candidate': ['com.apple.driver.AppleMobileFileIntegrity', 'com.apple.driver.ApplePMGR'],
    'native-owner-mobile-graphics-candidate': ['com.apple.iokit.IOMobileGraphicsFamily', 'com.apple.iokit.IOSurface'],
}


def sha(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def qualify(kernel, modules):
    plan_path = kernel.with_suffix('.json')
    if not kernel.is_file() or not plan_path.is_file():
        return f'{kernel} or its prelink record is missing'
    plan = json.loads(plan_path.read_text())
    if plan.get('original_sha256') != ORIGINAL:
        return f'{kernel} was not prelinked against the pinned 21H461 kernelcache'
    if sha(kernel) != plan.get('candidate_sha256'):
        return f'{kernel} differs from its prelink record'
    missing = [m for m in modules if m not in plan.get('components', []) or m not in plan.get('original_executable_sha256', {})]
    if missing:
        return f'{kernel} lacks prelinked components: {", ".join(missing)}'
    return None


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    record_path = OUT / 'nezha-references.json'
    record = json.loads(record_path.read_text()) if record_path.is_file() else {}
    pending = [name for name, modules in NAMES.items() if qualify(OUT / (name + '.macho'), modules)]
    if pending:
        source = Path(os.environ.get('NEZHA_REFERENCE_KERNEL') or ROOT.parent / 'kernel/kernel.macho')
        problem = qualify(source, sorted({m for modules in NAMES.values() for m in modules}))
        if problem:
            raise SystemExit(problem + '\nBuild a prelinked kernel of this source first (for example the M1 configuration: '
                             '"unixnu build kernel" with CONFIG_XNU_BOOT_PROGRESS=n and no M2 archives), or set '
                             'NEZHA_REFERENCE_KERNEL to one.')
        digest = sha(source)
        for name in pending:
            for suffix in ('.macho', '.json'):
                target = OUT / (name + suffix)
                if target.is_symlink() or target.exists():
                    target.unlink()
                shutil.copyfile(source.with_suffix(suffix), target)
            record[name] = dict(source=str(source), candidate_sha256=digest)
        record_path.write_text(json.dumps(record, indent=2) + '\n')
    for name, modules in NAMES.items():
        problem = qualify(OUT / (name + '.macho'), modules)
        if problem:
            raise SystemExit(problem)
        print(f'reference {name}: {json.loads((OUT / (name + ".json")).read_text())["candidate_sha256"]}')


if __name__ == '__main__':
    main()
