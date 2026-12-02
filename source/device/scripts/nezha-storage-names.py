#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the bound storage objects and give them the names the kernel link derives.

build-xnu-4k-baseline.sh, linking RAM and VirtIO block transports together, re-hashes "<archive stem without
lib>.o" next to each archive against that directory's bindings.json. Since the component rename those names
are VirtioMmioBlock.o and RamBlock.o, while build-arm-driver.py still writes NativeVirtioBlock.o and
NativeRamBlock.o (and binds those). This step runs after the build-virtio-mmio-bindings.py entries, checks
that each bindings record describes the compiled object, that the RAM object imports no persistent store and
that its original-class imports are a subset of the linked VirtIO bindings, and copies each object to the
derived name (same bytes, so the baseline's own hash comparison is unchanged).
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def bound(directory, compiled, derived):
    directory = ROOT / directory
    record = json.loads((directory / 'bindings.json').read_text())
    if record['compiled_object_sha256'] != sha(directory / compiled):
        raise SystemExit(f'{directory}/bindings.json does not describe {compiled}')
    shutil.copyfile(directory / compiled, directory / derived)
    return record


def main():
    virtio = Path(os.environ.get('XNU_NATIVE_VIRTIO_BLOCK_ARCHIVE') or ROOT / 'build/virtio-mmio-block/libVirtioMmioBlock.a')
    virtio_record = bound(virtio.parent.relative_to(ROOT), 'NativeVirtioBlock.o', 'VirtioMmioBlock.o')
    ram_record = bound('build/ram-block', 'NativeRamBlock.o', 'RamBlock.o')
    undefined = subprocess.check_output(['xcrun', 'nm', '-u', str(ROOT / 'build/ram-block/NativeRamBlock.o')], text=True)
    if 'native_ufs_store' in undefined and not json.loads((ROOT / 'build/nezha-ram-block/nezha-ram-block.json').read_text()).get('persistent_ufs_store'):
        raise SystemExit('NativeRamBlock.o imports a persistent store: run nezha-ram-block.py before component:RamBlock')
    if not (ROOT / 'build/nezha-ram-block/nezha-ram-block.json').is_file():
        raise SystemExit('RamBlock was not staged by nezha-ram-block.py')
    extra = {n: v for n, v in ram_record['bindings'].items() if virtio_record['bindings'].get(n) != v}
    if extra:
        raise SystemExit(f'RAM transport imports differ from the linked VirtIO bindings: {sorted(extra)}')
    verified = 'NATIVE_VERIFIED_BLOCK=1' in (virtio.parent / 'compile-command.json').read_text()
    print(f'storage objects: {virtio.parent.name} ({"verified policy" if verified else "unverified"}) '
          f'{len(virtio_record["bindings"])} original imports; RAM-only RamBlock {len(ram_record["bindings"])}')


if __name__ == '__main__':
    main()
