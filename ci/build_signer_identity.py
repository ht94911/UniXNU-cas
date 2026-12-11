#!/usr/bin/env python3
"""Build and verify only the changed signer; retain the proven APNs runtime."""
import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    subprocess.run(list(map(str, args)), check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    work = parser.parse_args().work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('signer', ROOT / 'signer/signer.py')
    signer = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(signer)
    host_library = work / 'host/libunixnu-ldid.dylib'
    host = signer.build(host_library, host=True)
    tests = work / 'signer-identity-test'
    run(sys.executable, ROOT / 'ci/test_signer_identity.py', '--library', host_library,
        '--tool', host['tool'], '--work', tests)
    result = json.loads((tests / 'result.json').read_text())
    assert result['passed'] == 9 and result['native_codesign_verified']
    runtime = work / 'appsync-runtime'
    runtime.mkdir(exist_ok=True)
    target_library = runtime / 'libunixnu-ldid.dylib'
    target = signer.build(target_library)
    run('codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
        '--identifier', 'org.unixnu.appsync.ldid', target_library)
    run('codesign', '--verify', '--strict', target_library)
    target['signed_sha256'] = signer.sha(target_library)
    result['target'] = target
    result['provenance'] = json.loads((ROOT / 'ci/signer-provenance.json').read_text())
    (runtime / 'signer-identity-qualified.json').write_text(json.dumps(result, indent=2) + '\n')
    cache = Path(target['cache'])
    for name in ('libplist.a', 'ldid-library.o', 'libcrypto.a'):
        destination = runtime / 'signer-relink' / name
        destination.parent.mkdir(exist_ok=True)
        shutil.copyfile(cache / name, destination)
    shutil.copytree(cache / 'licenses', runtime / 'signer-licenses')
    print('IOS27_SIGNER_IDENTITY_QUALIFIED', target['signed_sha256'], flush=True)


if __name__ == '__main__':
    main()
