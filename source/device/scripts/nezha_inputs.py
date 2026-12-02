#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Local Apple inputs of the cas M2 builders, linked into the device's .cache/firmware.

The upstream builders read the original kernelcache and target volumes from .cache/firmware (the device
repository's directory that every build tree links). On this host they come from the IPSW member cache of
"unixnu ipsw fetch" (<out>/ipsw/21H461, or $NEZHA_IPSW_CACHE): nothing is downloaded or copied, the links
are checked against the pinned digests, and a verified link is remembered next to it.
"""
import hashlib
import json
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIRMWARE = ROOT / '.cache/firmware'
KERNELCACHE_SHA256 = 'f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7'
SYSTEMOS_SHA256 = 'b4908cde41d23e6bc05e6af51a2c9eeb00cf0f863a6a18b1600c96a3fd70414f'
SYSTEMOS_BYTES = 3303014400


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(8 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def ipsw_cache():
    # tree = <out>/<device>/<os_profile>/<config>/tree
    return Path(os.environ.get('NEZHA_IPSW_CACHE') or ROOT.parents[3] / 'ipsw/21H461')


def link(name, source, digest, size=None):
    """FIRMWARE/name -> source, after checking size and sha256 (the check is remembered per source identity)."""
    source = Path(source).resolve()
    if not source.is_file():
        raise SystemExit(f'{source} is missing: run "unixnu ipsw fetch" (or set NEZHA_IPSW_CACHE)')
    stat = source.stat()
    if size is not None and stat.st_size != size:
        raise SystemExit(f'{source} has {stat.st_size} bytes, expected {size}')
    target = FIRMWARE / name
    stamp = target.with_name(target.name + '.cas-verified.json')
    identity = dict(source=str(source), size=stat.st_size, mtime_ns=stat.st_mtime_ns, sha256=digest)
    target.parent.mkdir(parents=True, exist_ok=True)
    if not (target.is_symlink() and target.resolve() == source and stamp.is_file() and
            json.loads(stamp.read_text()) == identity):
        if sha256(source) != digest:
            raise SystemExit(f'{source} does not match sha256 {digest}')
        if target.is_symlink() or target.exists():
            target.unlink()
        target.symlink_to(source)
        stamp.write_text(json.dumps(identity, indent=2) + '\n')
    return target


def kernelcache():
    """For scripts/audit-amfi-pmgr-contract.py, which inspects the target AppleT8011PMGR in the supplied cache."""
    return link('kernelcache.macho/kernelcache.release.ipad7.decompressed', ipsw_cache() / 'kernelcache.decompressed',
                KERNELCACHE_SHA256)


def systemos():
    """The Cryptex1,SystemOS member: a raw APFS container, also the SystemOS window of userdata-root.img."""
    return link('target-volumes/044-76034-038.dmg', ipsw_cache() / '044-76034-038.dmg', SYSTEMOS_SHA256, SYSTEMOS_BYTES)


if __name__ == '__main__':
    print(kernelcache())
    print(systemos())
