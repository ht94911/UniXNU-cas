#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bundle the two original trust caches of iPadOS 17.7.11 (21H461, j120ap) for the cas payload.

Runs UniXNU scripts/build-original-system-trust.py, which reads the full IPSW zip
(refer/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw) and .cache/firmware/target-volumes/static-trustcache.bin.
This host keeps only the IPSW members "unixnu ipsw fetch" extracted (<out>/ipsw/21H461, $NEZHA_IPSW_CACHE), so a
generated copy of the upstream script reads the same two names through a small member reader instead of the
zip: BuildManifest.plist (read once from the IPSW URL of the OS profile with HTTP ranges and kept in
.cache/firmware/ipsw/) and Firmware/044-76034-038.dmg.trustcache (the cached Cryptex1,SystemTrustCache IM4P).
static-trustcache.bin is the payload of the cached StaticTrustCache IM4P (Firmware/044-76040-038.dmg.trustcache).
Every upstream check remains: both j120ap manifest digests of the system IM4P, the IM4P structure, both module
digests and their version-2 layout. The result is build/original-static-system-trust/original-static-system.bundle
(sha256 7416ca4f..., listed in the OS profile's trust_cache_sha256): pass it as "unixnu payload --trust-cache".

usage: python3 <tree>/scripts/nezha-original-system-trust.py
"""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import nezha_inputs  # noqa: E402

FIRMWARE = ROOT / '.cache/firmware'
OUT = ROOT / 'build/original-static-system-trust'
URL = ('https://updates.cdn-apple.com/2025SpringFCS/fullrestores/122-77166/DCA6CFE8-90E9-4B92-880D-3DE171798E40/'
       'iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw')
BUNDLE_SHA256 = '7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7'
MEMBERS = {'Firmware/044-76034-038.dmg.trustcache': '9742f3d566369e6c48f63b3dc0740b06c243d13c6650e25bbf44616e13d6d097',
           'Firmware/044-76040-038.dmg.trustcache': '4563bdbf6ed8f72237d45dbba3ccde432634338f95c10d79d5d4631678a97c7c'}


def member(name):
    path = nezha_inputs.ipsw_cache() / Path(name).name
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != MEMBERS[name]:
        raise SystemExit(f'{path} is not the IPSW member {name}')
    return path


def manifest():
    path = FIRMWARE / 'ipsw/BuildManifest.plist'
    if not path.is_file():
        from unixnu.ipsw import RangeFile
        data = zipfile.ZipFile(RangeFile(URL)).read('BuildManifest.plist')
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    parsed = plistlib.loads(path.read_bytes())
    if parsed.get('ProductBuildVersion') != '21H461' or 'iPad7,1' not in parsed.get('SupportedProductTypes', []):
        raise SystemExit(f'{path} is not the 21H461 iPad7,1 manifest')
    return path


def main():
    from unixnu.ipsw import im4p_payload
    static = FIRMWARE / 'target-volumes/static-trustcache.bin'
    static.parent.mkdir(parents=True, exist_ok=True)
    static.write_bytes(im4p_payload(member('Firmware/044-76040-038.dmg.trustcache').read_bytes()))
    paths = {'BuildManifest.plist': str(manifest()),
             'Firmware/044-76034-038.dmg.trustcache': str(member('Firmware/044-76034-038.dmg.trustcache'))}
    text = (ROOT / 'scripts/build-original-system-trust.py').read_text()
    replacements = [
        ("ROOT = Path(__file__).resolve().parents[1]",
         f"ROOT = Path({str(ROOT)!r})\n\n\n"
         "class _CasMembers:\n"
         "    # The IPSW members this script reads, from the cas member cache (scripts/nezha-original-system-trust.py).\n"
         f"    paths = {json.dumps(paths)}\n\n"
         "    def read(self, name):\n"
         "        return Path(self.paths[name]).read_bytes()\n"),
        ("with zipfile.ZipFile(ROOT / 'refer/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw') as archive:",
         "with __import__('contextlib').nullcontext(_CasMembers()) as archive:"),
    ]
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit('scripts/build-original-system-trust.py changed: ' + old[:50])
        text = text.replace(old, new)
    OUT.mkdir(parents=True, exist_ok=True)
    script = OUT / 'build-original-system-trust.cas.py'
    script.write_text(text)
    subprocess.run([sys.executable, script], check=True, env=dict(os.environ, PYTHONPATH=str(ROOT / 'scripts')))
    bundle = OUT / 'original-static-system.bundle'
    if hashlib.sha256(bundle.read_bytes()).hexdigest() != BUNDLE_SHA256:
        raise SystemExit(f'{bundle} is not the pinned bundle {BUNDLE_SHA256}')
    print('trust cache bundle:', bundle)


if __name__ == '__main__':
    main()
